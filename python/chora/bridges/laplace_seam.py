"""ADR-0022 (`LAPLACE-308`) Two-Scale ``Laplace`` <-> ``Chora`` Calibration & Timeline Seam.

Implements both halves of the ``Laplace`` (:8350) <-> ``Chora`` (:8200) two-scale loop while
keeping ``src/core/`` 100% pure and zero-sibling:

1. **Empirical Histogram Calibration (``calibrate_des_model_from_laplace_histograms``)**:
   Binds ``laplace_calibrated`` empirical syscall/lock/DMA latency distributions (``p50``,
   ``p95``, ``p99``, and/or bucket CDFs) with canonical ``sha256:<64-hex>`` digests into a
   ``chora.model-v1`` (``mode: "des_calendar"``), leaving every unmapped parameter slot
   ``unbound`` (zero guessing, ``CHORA-INV-03``).

2. **Deterministic DES Sweep -> ``laplace.schedule-v1`` Lowering
   (``sweep_des_for_laplace_timeline``)**:
   Executes a deterministic ``des_calendar`` sweep via C++17 ``kernel_v1`` (enforcing ``< 1 ms``
   provenance pre-flight and two-lane Oikos admission) and lowers any minimal violating
   ``chora.witness-v1`` directly into a ``laplace.schedule-v1``-ready ``import_chora_timeline``
   envelope carrying ``origin_witness_ref``, ``master_seed``, and concrete ``events[]`` for
   ``fsync_stall``, ``packet_drop``, and ``lease_expire`` (plus lock/DMA/power-cut events).
"""

from __future__ import annotations

import copy
import json
import math
import re
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from chora import kernel_v1, schema
from chora.canonical import digest, dumps, sha256
from chora.errors import ChoraError
from chora.workspace import Workspace

LAPLACE_SCHEDULE_SCHEMA = "laplace.schedule-v1"
LAPLACE_SCHEDULE_SCHEMA_URI = "https://krasforge.local/schemas/laplace.schedule-v1.json"
LAPLACE_CALIBRATION_RESPONSE_SCHEMA = "chora.laplace_calibration-v1"
LAPLACE_DES_SWEEP_RESPONSE_SCHEMA = "chora.laplace_des_sweep-v1"

DEFAULT_VIRTUAL_CLOCK_START_NS = 1_766_707_200_000_000_000
DEFAULT_QUANTUM_RBC = 5000
DEFAULT_X_SCRAMBLE_MODE = "seeded_splitmix64"

_UNIT_TO_NS: dict[str, float] = {
    "ns": 1.0,
    "us": 1_000.0,
    "ms": 1_000_000.0,
    "s": 1_000_000_000.0,
}
_UNIT_SUFFIXES = ("ns", "us", "ms", "s")
_QUANTILE_SUFFIXES = ("p50", "p95", "p99", "min", "max", "mean")
_Z_99 = 2.3263478740408408
_SAFE_ID_RE = re.compile(r"[^A-Za-z0-9_-]+")


@dataclass(frozen=True)
class EmpiricalHistogram:
    """Validated Laplace empirical syscall/lock/DMA latency histogram."""

    metric: str
    category: str
    unit: str | None
    p50: float
    p95: float
    p99: float
    min_val: float | None
    max_val: float | None
    mean_val: float | None
    buckets: tuple[tuple[float, float], ...]  # (upper_bound, cumulative_prob)
    source_ref: str
    source_digest: str
    target_param: str | None = None


def _u64_safe_plain(value: Any, path: str = "$") -> Any:
    """Canonical JSON normalizer allowing exact uint64 timestamps (e.g. ``virtual_clock_start_ns``)."""
    if value is None or isinstance(value, (bool, str)):
        return value
    if isinstance(value, int):
        if value < -(1 << 63) or value >= (1 << 64):
            raise ChoraError("json.number", f"{path} exceeds 64-bit integer range")
        return value
    if isinstance(value, float):
        if not math.isfinite(value):
            raise ChoraError("json.number", f"{path} is not finite")
        if value == 0.0:
            return 0
        return int(value) if value.is_integer() and abs(value) <= (1 << 53) - 1 else value
    if isinstance(value, (list, tuple)):
        return [_u64_safe_plain(v, f"{path}[{i}]") for i, v in enumerate(value)]
    if isinstance(value, Mapping):
        return {str(k): _u64_safe_plain(v, f"{path}.{k}") for k, v in value.items()}
    raise ChoraError("json.type", f"{path} must not be {type(value).__name__}")


def _dumps_u64(value: Any) -> str:
    return json.dumps(
        _u64_safe_plain(value),
        sort_keys=True,
        separators=(",", ":"),
        ensure_ascii=False,
        allow_nan=False,
    )


def _digest_u64(value: Any) -> str:
    return sha256(_dumps_u64(value))


def _finite_nonneg(val: Any, label: str) -> float:
    if isinstance(val, bool) or not isinstance(val, (int, float)):
        raise ChoraError("laplace.histogram_invalid", f"{label} must be a finite non-negative number")
    out = float(val)
    if not math.isfinite(out) or out < 0.0:
        raise ChoraError("laplace.histogram_invalid", f"{label} must be a finite non-negative number")
    return out


def _normalize_buckets(raw: Mapping[str, Any], metric: str) -> tuple[tuple[float, float], ...]:
    """Parse and validate empirical CDF buckets into monotonic ``((edge, cdf), ...)`` pairs."""
    raw_buckets = raw.get("buckets")
    raw_cdf = raw.get("cdf")
    pairs: list[tuple[float, float]] = []

    if raw_buckets is not None:
        if not isinstance(raw_buckets, Sequence) or isinstance(raw_buckets, (str, bytes)) or not raw_buckets:
            raise ChoraError("laplace.histogram_invalid", f"{metric}.buckets must be a non-empty list")
        has_cdf = False
        has_counts = False
        edges: list[float] = []
        vals: list[float] = []
        for idx, item in enumerate(raw_buckets):
            if isinstance(item, Mapping):
                edge_raw = None
                for k in ("le", "upper_bound", "edge", "le_ms", "le_us", "le_ns"):
                    if k in item:
                        edge_raw = item[k]
                        break
                if edge_raw is None:
                    raise ChoraError("laplace.histogram_invalid", f"{metric}.buckets[{idx}] missing upper bound ('le')")
                edge = _finite_nonneg(edge_raw, f"{metric}.buckets[{idx}].le")
                if "cdf" in item or "cum_prob" in item:
                    has_cdf = True
                    prob = _finite_nonneg(item.get("cdf", item.get("cum_prob")), f"{metric}.buckets[{idx}].cdf")
                    if prob > 1.0 + 1e-9:
                        raise ChoraError("laplace.histogram_invalid", f"{metric}.buckets[{idx}].cdf exceeds 1.0")
                    edges.append(edge)
                    vals.append(min(1.0, prob))
                elif "count" in item:
                    has_counts = True
                    cnt = _finite_nonneg(item["count"], f"{metric}.buckets[{idx}].count")
                    edges.append(edge)
                    vals.append(cnt)
                else:
                    raise ChoraError(
                        "laplace.histogram_invalid",
                        f"{metric}.buckets[{idx}] requires 'cdf'/'cum_prob' or 'count'",
                    )
            elif isinstance(item, Sequence) and not isinstance(item, (str, bytes)) and len(item) == 2:
                has_cdf = True
                edge = _finite_nonneg(item[0], f"{metric}.buckets[{idx}][0]")
                prob = _finite_nonneg(item[1], f"{metric}.buckets[{idx}][1]")
                if prob > 1.0 + 1e-9:
                    raise ChoraError("laplace.histogram_invalid", f"{metric}.buckets[{idx}][1] exceeds 1.0")
                edges.append(edge)
                vals.append(min(1.0, prob))
            else:
                raise ChoraError("laplace.histogram_invalid", f"{metric}.buckets[{idx}] must be an object or [edge, cdf]")

        if has_cdf and has_counts:
            raise ChoraError("laplace.histogram_invalid", f"{metric}.buckets cannot mix 'cdf' and 'count' entries")
        if has_counts:
            total = sum(vals)
            if total <= 0.0:
                raise ChoraError("laplace.histogram_invalid", f"{metric}.buckets total count must be > 0")
            running = 0.0
            for e, c in zip(edges, vals, strict=True):
                running += c
                pairs.append((e, min(1.0, running / total)))
        else:
            pairs = list(zip(edges, vals, strict=True))
    elif isinstance(raw_cdf, Mapping):
        raw_edges = raw_cdf.get("edges")
        raw_probs = raw_cdf.get("cdf", raw_cdf.get("probs"))
        raw_counts = raw_cdf.get("counts")
        if not isinstance(raw_edges, Sequence) or isinstance(raw_edges, (str, bytes)) or not raw_edges:
            raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf.edges must be a non-empty list")
        edges = [_finite_nonneg(e, f"{metric}.cdf.edges[{i}]") for i, e in enumerate(raw_edges)]
        if raw_probs is not None:
            if not isinstance(raw_probs, Sequence) or isinstance(raw_probs, (str, bytes)) or len(raw_probs) != len(edges):
                raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf.cdf length must match edges")
            for i, p_raw in enumerate(raw_probs):
                p = _finite_nonneg(p_raw, f"{metric}.cdf.cdf[{i}]")
                if p > 1.0 + 1e-9:
                    raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf.cdf[{i}] exceeds 1.0")
                pairs.append((edges[i], min(1.0, p)))
        elif raw_counts is not None:
            if not isinstance(raw_counts, Sequence) or isinstance(raw_counts, (str, bytes)) or len(raw_counts) != len(edges):
                raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf.counts length must match edges")
            counts = [_finite_nonneg(c, f"{metric}.cdf.counts[{i}]") for i, c in enumerate(raw_counts)]
            total = sum(counts)
            if total <= 0.0:
                raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf.counts total must be > 0")
            running = 0.0
            for e, c in zip(edges, counts, strict=True):
                running += c
                pairs.append((e, min(1.0, running / total)))
        else:
            raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf requires 'cdf' or 'counts'")
    elif isinstance(raw_cdf, Sequence) and not isinstance(raw_cdf, (str, bytes)):
        if not raw_cdf:
            raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf must not be empty")
        for idx, item in enumerate(raw_cdf):
            if not isinstance(item, Sequence) or isinstance(item, (str, bytes)) or len(item) != 2:
                raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf[{idx}] must be [edge, prob]")
            edge = _finite_nonneg(item[0], f"{metric}.cdf[{idx}][0]")
            prob = _finite_nonneg(item[1], f"{metric}.cdf[{idx}][1]")
            if prob > 1.0 + 1e-9:
                raise ChoraError("laplace.histogram_invalid", f"{metric}.cdf[{idx}][1] exceeds 1.0")
            pairs.append((edge, min(1.0, prob)))

    if pairs:
        for i in range(1, len(pairs)):
            if pairs[i][0] < pairs[i - 1][0] - 1e-12:
                raise ChoraError("laplace.histogram_invalid", f"{metric} bucket edges must be non-decreasing")
            if pairs[i][1] < pairs[i - 1][1] - 1e-12:
                raise ChoraError("laplace.histogram_invalid", f"{metric} bucket CDF probabilities must be non-decreasing")
    return tuple(pairs)


def _quantile_from_cdf(buckets: tuple[tuple[float, float], ...], q: float) -> float:
    """Deterministically invert a monotonic bucket CDF at quantile ``q`` in ``[0, 1]``."""
    prev_edge = 0.0
    prev_p = 0.0
    for edge, prob in buckets:
        if prob >= q - 1e-12:
            if prob <= prev_p + 1e-12:
                return edge
            frac = max(0.0, min(1.0, (q - prev_p) / (prob - prev_p)))
            return prev_edge + frac * (edge - prev_edge)
        prev_edge = edge
        prev_p = prob
    return buckets[-1][0]


def _parse_single_histogram(
    metric: str,
    raw: Mapping[str, Any],
    *,
    default_unit: str | None,
    top_source_ref: str | None,
    top_context: Mapping[str, Any],
) -> EmpiricalHistogram:
    if not isinstance(raw, Mapping):
        raise ChoraError("laplace.histogram_invalid", f"histogram {metric!r} must be a JSON object")

    unit_raw = raw.get("unit", default_unit)
    unit: str | None = None
    if unit_raw is not None:
        unit = str(unit_raw).strip().lower()
        if not unit:
            unit = None

    category = str(raw.get("category", raw.get("kind", "syscall"))).strip() or "syscall"
    buckets = _normalize_buckets(raw, metric)

    def _opt_num(key: str) -> float | None:
        if key not in raw or raw[key] is None:
            return None
        return _finite_nonneg(raw[key], f"{metric}.{key}")

    p50 = _opt_num("p50")
    p95 = _opt_num("p95")
    p99 = _opt_num("p99")
    min_val = _opt_num("min")
    max_val = _opt_num("max")
    mean_val = _opt_num("mean")

    if buckets:
        if p50 is None:
            p50 = _quantile_from_cdf(buckets, 0.50)
        if p95 is None:
            p95 = _quantile_from_cdf(buckets, 0.95)
        if p99 is None:
            p99 = _quantile_from_cdf(buckets, 0.99)
        if min_val is None:
            min_val = buckets[0][0]
        if max_val is None:
            max_val = buckets[-1][0]

    if p50 is None or p95 is None or p99 is None:
        raise ChoraError(
            "laplace.histogram_invalid",
            f"histogram {metric!r} must supply p50/p95/p99 quantiles or bucket CDFs",
        )
    if p50 > p95 + 1e-12 or p95 > p99 + 1e-12:
        raise ChoraError(
            "laplace.histogram_invalid",
            f"histogram {metric!r} quantiles must satisfy p50 ({p50}) <= p95 ({p95}) <= p99 ({p99})",
        )
    if min_val is not None and min_val > p50 + 1e-12:
        raise ChoraError("laplace.histogram_invalid", f"histogram {metric!r} min ({min_val}) exceeds p50 ({p50})")
    if max_val is not None and max_val + 1e-12 < p99:
        raise ChoraError("laplace.histogram_invalid", f"histogram {metric!r} max ({max_val}) is below p99 ({p99})")

    raw_digest = raw.get("source_digest", raw.get("digest", raw.get("histogram_sha256")))
    if raw_digest is not None:
        if not kernel_v1.is_valid_sha256_digest(raw_digest):
            raise ChoraError(
                "laplace.digest_invalid",
                f"histogram {metric!r} has invalid source_digest {raw_digest!r}; expected 'sha256:<64-hex>'",
            )
        source_digest = str(raw_digest)
    else:
        canonical_payload: dict[str, Any] = {
            "metric": metric,
            "category": category,
            "unit": unit,
            "p50": p50,
            "p95": p95,
            "p99": p99,
            "min": min_val,
            "max": max_val,
            "mean": mean_val,
            "buckets": [[e, p] for e, p in buckets],
            "context": dict(top_context),
        }
        source_digest = f"sha256:{digest(canonical_payload)}"

    raw_ref = raw.get("source_ref")
    if isinstance(raw_ref, str) and raw_ref.strip():
        source_ref = raw_ref.strip()
    elif top_source_ref:
        source_ref = f"{top_source_ref}#{metric}"
    else:
        source_ref = f"laplace://histogram/{metric}"

    target_param_raw = raw.get("target_param", raw.get("parameter"))
    target_param = str(target_param_raw).strip() if isinstance(target_param_raw, str) and target_param_raw.strip() else None

    return EmpiricalHistogram(
        metric=metric,
        category=category,
        unit=unit,
        p50=p50,
        p95=p95,
        p99=p99,
        min_val=min_val,
        max_val=max_val,
        mean_val=mean_val,
        buckets=buckets,
        source_ref=source_ref,
        source_digest=source_digest,
        target_param=target_param,
    )


def _parse_laplace_histograms(laplace_histograms: Mapping[str, Any]) -> dict[str, EmpiricalHistogram]:
    """Parse a Laplace histogram bundle (either envelope with ``histograms`` or metric->spec mapping)."""
    if not isinstance(laplace_histograms, Mapping) or not laplace_histograms:
        raise ChoraError("laplace.histogram_invalid", "laplace_histograms must be a non-empty JSON object")

    top_source_ref = str(laplace_histograms["source_ref"]).strip() if isinstance(laplace_histograms.get("source_ref"), str) else None
    default_unit = str(laplace_histograms["unit"]).strip().lower() if isinstance(laplace_histograms.get("unit"), str) else None
    top_context = {
        k: laplace_histograms[k]
        for k in ("schema", "trace_sha256", "transcript_sha256", "laplace_binary_sha256", "target_sha256")
        if k in laplace_histograms
    }

    parsed: dict[str, EmpiricalHistogram] = {}
    if "histograms" in laplace_histograms:
        entries = laplace_histograms["histograms"]
        if isinstance(entries, Mapping):
            for metric_name, raw_entry in sorted(entries.items()):
                name = str(metric_name).strip()
                if not name:
                    raise ChoraError("laplace.histogram_invalid", "histogram metric name must be non-empty")
                parsed[name] = _parse_single_histogram(
                    name,
                    raw_entry,
                    default_unit=default_unit,
                    top_source_ref=top_source_ref,
                    top_context=top_context,
                )
        elif isinstance(entries, Sequence) and not isinstance(entries, (str, bytes)):
            for idx, raw_entry in enumerate(entries):
                if not isinstance(raw_entry, Mapping):
                    raise ChoraError("laplace.histogram_invalid", f"histograms[{idx}] must be an object")
                name_raw = raw_entry.get("name", raw_entry.get("metric", raw_entry.get("operation", raw_entry.get("parameter"))))
                if not isinstance(name_raw, str) or not name_raw.strip():
                    raise ChoraError("laplace.histogram_invalid", f"histograms[{idx}] requires 'name' or 'metric'")
                name = name_raw.strip()
                parsed[name] = _parse_single_histogram(
                    name,
                    raw_entry,
                    default_unit=default_unit,
                    top_source_ref=top_source_ref,
                    top_context=top_context,
                )
        else:
            raise ChoraError("laplace.histogram_invalid", "'histograms' must be an object or list of histogram objects")
    else:
        meta_keys = {
            "$schema",
            "schema",
            "source_ref",
            "unit",
            "trace_sha256",
            "transcript_sha256",
            "laplace_binary_sha256",
            "target_sha256",
        }
        for metric_name, raw_entry in sorted(laplace_histograms.items()):
            if metric_name in meta_keys:
                continue
            name = str(metric_name).strip()
            parsed[name] = _parse_single_histogram(
                name,
                raw_entry,
                default_unit=default_unit,
                top_source_ref=top_source_ref,
                top_context=top_context,
            )

    if not parsed:
        raise ChoraError("laplace.histogram_invalid", "laplace_histograms contains no histogram entries")
    return parsed


def _split_unit_suffix(name: str) -> tuple[str, str | None]:
    for u in _UNIT_SUFFIXES:
        suffix = f"_{u}"
        if name.endswith(suffix) and len(name) > len(suffix):
            return name[: -len(suffix)], u
    return name, None


def _convert_unit(value: float, src_unit: str | None, dst_unit: str | None) -> float:
    if src_unit is None or dst_unit is None or src_unit == dst_unit:
        return value
    if src_unit in _UNIT_TO_NS and dst_unit in _UNIT_TO_NS:
        return value * (_UNIT_TO_NS[src_unit] / _UNIT_TO_NS[dst_unit])
    return value


def _match_parameter_to_histogram(
    param_name: str,
    histograms: Mapping[str, EmpiricalHistogram],
    explicit_param_to_metric: Mapping[str, str],
) -> tuple[EmpiricalHistogram, str | None, str | None] | None:
    """Resolve ``param_name`` to ``(histogram, quantile_selector, target_unit)`` with zero guessing."""
    # 1. Explicit parameter_map or histogram target_param
    if param_name in explicit_param_to_metric:
        metric = explicit_param_to_metric[param_name]
        if metric in histograms:
            _, p_unit = _split_unit_suffix(param_name)
            return histograms[metric], None, p_unit

    # 2. Exact metric name match
    if param_name in histograms:
        _, p_unit = _split_unit_suffix(param_name)
        return histograms[param_name], None, p_unit

    # 3. Unit-suffixed match (e.g. metric "fsync_stall" <-> param "fsync_stall_ms")
    param_base, param_unit = _split_unit_suffix(param_name)
    if param_unit is not None and param_base in histograms:
        return histograms[param_base], None, param_unit

    # 4. Quantile-suffixed match (e.g. "fsync_stall_p99", "fsync_stall_p99_ms", "fsync_stall_ms_p99")
    for q in _QUANTILE_SUFFIXES:
        q_suffix = f"_{q}"
        if param_name.endswith(q_suffix):
            stem = param_name[: -len(q_suffix)]
            if stem in histograms:
                _, stem_unit = _split_unit_suffix(stem)
                return histograms[stem], q, stem_unit
            stem_base, stem_unit = _split_unit_suffix(stem)
            if stem_unit is not None and stem_base in histograms:
                return histograms[stem_base], q, stem_unit
        if param_unit is not None and param_base.endswith(q_suffix):
            stem = param_base[: -len(q_suffix)]
            if stem in histograms:
                return histograms[stem], q, param_unit
            for metric_name, hist in histograms.items():
                m_base, _ = _split_unit_suffix(metric_name)
                if m_base == stem:
                    return hist, q, param_unit

    # 5. Same base name with different declared time units (e.g. metric "fsync_stall_us" <-> param "fsync_stall_ms")
    if param_unit is not None:
        for metric_name, hist in histograms.items():
            m_base, m_unit = _split_unit_suffix(metric_name)
            if m_base == param_base and (m_unit is not None or hist.unit in _UNIT_TO_NS):
                return hist, None, param_unit

    return None


def _cast_param_value(val: float, param_type: str) -> int | float:
    if param_type in ("u64", "i64"):
        return round(val)
    return float(val)


def _calibrate_stochastic_entry(stoch: dict[str, Any], hist: EmpiricalHistogram, target_unit: str | None) -> bool:
    """Deterministically calibrate a declared ``stochastic`` distribution from empirical quantiles."""
    src_unit = hist.unit or _split_unit_suffix(hist.metric)[1]
    p50 = _convert_unit(hist.p50, src_unit, target_unit)
    p99 = _convert_unit(hist.p99, src_unit, target_unit)
    lo = _convert_unit(hist.min_val if hist.min_val is not None else hist.p50, src_unit, target_unit)
    hi = _convert_unit(hist.max_val if hist.max_val is not None else hist.p99, src_unit, target_unit)
    mean_v = _convert_unit(hist.mean_val if hist.mean_val is not None else hist.p50, src_unit, target_unit)

    dist = str(stoch.get("dist", ""))
    if dist == "uniform":
        stoch["min"] = float(lo)
        stoch["max"] = float(max(hi, lo))
        return True
    if dist == "normal":
        sigma = max(1e-9, (p99 - p50) / _Z_99) if p99 > p50 else 0.0
        stoch["mu"] = float(p50)
        stoch["sigma"] = float(sigma)
        return True
    if dist == "lognormal" and p50 > 0.0 and p99 >= p50:
        mu = math.log(p50)
        sigma = max(1e-9, (math.log(p99) - mu) / _Z_99) if p99 > p50 else 0.0
        stoch["mu"] = float(mu)
        stoch["sigma"] = float(sigma)
        return True
    if dist == "exponential" and mean_v > 0.0:
        stoch["rate"] = float(1.0 / mean_v)
        return True
    if dist == "poisson":
        stoch["mean"] = float(max(0.0, mean_v))
        return True
    return False


def calibrate_des_model_with_metadata(
    model_template: Mapping[str, Any],
    laplace_histograms: Mapping[str, Any],
    *,
    parameter_map: Mapping[str, str] | None = None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Bind Laplace empirical latency histograms into a ``des_calendar`` ``chora.model-v1``.

    Returns ``(calibrated_model, calibration_metadata)``.
    Unmapped slots are left ``unbound`` (zero guessing!). Every bound slot receives
    ``source_kind: "laplace_calibrated"`` with a valid ``sha256:<64-hex>`` ``source_digest``.
    """
    calibrated = copy.deepcopy(dict(model_template))
    schema.check("chora.model-v1", calibrated)
    if calibrated.get("mode") != "des_calendar":
        raise ChoraError(
            "laplace.mode",
            f"calibrate_des_model_from_laplace_histograms requires mode='des_calendar', got {calibrated.get('mode')!r}",
        )

    histograms = _parse_laplace_histograms(laplace_histograms)

    # Build explicit parameter -> metric lookup from parameter_map and histogram target_param
    explicit_param_to_metric: dict[str, str] = {}
    for metric_name, hist in histograms.items():
        if hist.target_param is not None:
            explicit_param_to_metric[hist.target_param] = metric_name
    if parameter_map:
        for k, v in parameter_map.items():
            k_str, v_str = str(k), str(v)
            if v_str in histograms:
                explicit_param_to_metric[k_str] = v_str
            elif k_str in histograms:
                explicit_param_to_metric[v_str] = k_str
            else:
                raise ChoraError("laplace.parameter_map", f"parameter_map entry ({k_str!r} -> {v_str!r}) matches no histogram")

    params: dict[str, dict[str, Any]] = calibrated.setdefault("parameters", {})
    bound_parameters: list[str] = []
    histogram_digests: dict[str, str] = {}
    bound_quantiles: dict[str, dict[str, Any]] = {}

    for param_name in sorted(params.keys()):
        spec = params[param_name]
        matched = _match_parameter_to_histogram(param_name, histograms, explicit_param_to_metric)
        if matched is None:
            # Zero guessing: leave unmapped slots strictly untouched (unbound stays unbound)
            continue

        hist, q_sel, target_unit = matched
        src_unit = hist.unit or _split_unit_suffix(hist.metric)[1]
        p_type = str(spec.get("type", "f64"))

        p50 = _convert_unit(hist.p50, src_unit, target_unit)
        p95 = _convert_unit(hist.p95, src_unit, target_unit)
        p99 = _convert_unit(hist.p99, src_unit, target_unit)
        min_v = _convert_unit(hist.min_val, src_unit, target_unit) if hist.min_val is not None else p50
        max_v = _convert_unit(hist.max_val, src_unit, target_unit) if hist.max_val is not None else p99
        mean_v = _convert_unit(hist.mean_val, src_unit, target_unit) if hist.mean_val is not None else p50

        if q_sel is not None:
            q_lookup = {
                "p50": p50,
                "p95": p95,
                "p99": p99,
                "min": min_v,
                "max": max_v,
                "mean": mean_v,
            }
            spec["value"] = _cast_param_value(q_lookup[q_sel], p_type)
            spec.pop("range", None)
        else:
            spec["value"] = _cast_param_value(p50, p_type)
            lo = min(min_v, p50)
            hi = max(p99, p50)
            if hi > lo:
                spec["range"] = [float(lo), float(hi)]
            else:
                spec.pop("range", None)

        spec["status"] = "bound"
        spec["source_kind"] = "laplace_calibrated"
        spec["source_ref"] = hist.source_ref
        spec["source_digest"] = hist.source_digest

        bound_parameters.append(param_name)
        histogram_digests[param_name] = hist.source_digest
        bound_quantiles[param_name] = {
            "metric": hist.metric,
            "category": hist.category,
            "unit": target_unit or src_unit,
            "p50": p50,
            "p95": p95,
            "p99": p99,
            "bucket_count": len(hist.buckets),
        }

    # Deterministically calibrate any declared stochastic distributions matching histograms
    calibrated_stochastic: list[str] = []
    stoch_map = calibrated.get("stochastic")
    if isinstance(stoch_map, dict):
        for stoch_name in sorted(stoch_map.keys()):
            matched = _match_parameter_to_histogram(stoch_name, histograms, explicit_param_to_metric)
            if matched is None:
                continue
            hist, _, target_unit = matched
            if _calibrate_stochastic_entry(stoch_map[stoch_name], hist, target_unit):
                calibrated_stochastic.append(stoch_name)

    schema.check("chora.model-v1", calibrated)
    preflight = kernel_v1.validate_provenance(calibrated)

    metadata: dict[str, Any] = {
        "schema": LAPLACE_CALIBRATION_RESPONSE_SCHEMA,
        "model_id": str(calibrated["model_id"]),
        "mode": "des_calendar",
        "provenance_status": preflight.status,
        "input_provenance_merkle_root": preflight.input_provenance_merkle_root,
        "bound_parameters": bound_parameters,
        "unbound_parameters": preflight.missing_parameters,
        "rejected_parameters": preflight.rejected_parameters,
        "calibrated_stochastic": calibrated_stochastic,
        "histogram_digests": histogram_digests,
        "bound_quantiles": bound_quantiles,
        "calibrated_model_sha256": digest(calibrated),
    }
    return calibrated, metadata


def calibrate_des_model_from_laplace_histograms(
    model_template: Mapping[str, Any],
    laplace_histograms: Mapping[str, Any],
    *,
    parameter_map: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    """Bind ``laplace_calibrated`` empirical syscall/lock/DMA latency distributions with SHA-256 digests
    into a ``chora.model-v1`` (``mode: "des_calendar"``), leaving unmapped slots ``unbound`` (zero guessing).
    """
    calibrated, _ = calibrate_des_model_with_metadata(
        model_template,
        laplace_histograms,
        parameter_map=parameter_map,
    )
    return calibrated


def _extract_duration_ns(
    param_point: Mapping[str, float],
    candidate_prefixes: tuple[str, ...],
    default_ns: int,
) -> int:
    """Extract a deterministic duration in nanoseconds from ``witness.parameter_point``."""
    lowered_items = [(k.lower(), float(v)) for k, v in sorted(param_point.items())]
    for prefix in candidate_prefixes:
        for k, v in lowered_items:
            if prefix not in k or not math.isfinite(v) or v < 0.0:
                continue
            _, unit = _split_unit_suffix(k)
            scale = _UNIT_TO_NS.get(unit or "ms", 1_000_000.0)
            return max(0, round(v * scale))
    return default_ns


def _classify_laplace_event_kind(transition_id: str, event_map: Mapping[str, str] | None) -> str:
    if event_map and transition_id in event_map:
        return str(event_map[transition_id])
    low = transition_id.lower()
    if any(tok in low for tok in ("fsync", "fdatasync", "flush_stall", "disk_stall")):
        return "fsync_stall"
    if any(tok in low for tok in ("packet_drop", "pkt_drop", "drop_packet", "net_drop", "network_drop")):
        return "packet_drop"
    if any(tok in low for tok in ("lease_expire", "lease_timeout", "lease_loss", "lease_expired")):
        return "lease_expire"
    if any(tok in low for tok in ("power_cut", "power_loss", "torn_flush", "crash_cut")):
        return "power_cut_drop_unflushed"
    if any(tok in low for tok in ("lock", "mutex", "futex")):
        return "lock_yield"
    if any(tok in low for tok in ("dma", "mmio", "bus_wait")):
        return "dma_stall"
    return "des_event"


def lower_witness_to_laplace_timeline(
    chora_witness: Mapping[str, Any],
    *,
    event_map: Mapping[str, str] | None = None,
    virtual_clock_start_ns: int = DEFAULT_VIRTUAL_CLOCK_START_NS,
    quantum_rbc: int = DEFAULT_QUANTUM_RBC,
    x_scramble_mode: str = DEFAULT_X_SCRAMBLE_MODE,
    max_events: int = 256,
) -> dict[str, Any]:
    """Lower a violating ``chora.witness-v1`` (``domain: "kernel_v1"``) directly into a
    ``laplace.schedule-v1``-ready ``import_chora_timeline`` envelope.
    """
    schema.check("chora.witness-v1", chora_witness)
    if chora_witness.get("domain") != "kernel_v1":
        raise ChoraError("laplace.witness_domain", f"expected kernel_v1 witness, got {chora_witness.get('domain')!r}")
    if isinstance(virtual_clock_start_ns, bool) or not isinstance(virtual_clock_start_ns, int) or virtual_clock_start_ns < 0:
        raise ChoraError("request.invalid", "virtual_clock_start_ns must be a non-negative integer")
    if isinstance(quantum_rbc, bool) or not isinstance(quantum_rbc, int) or quantum_rbc < 1:
        raise ChoraError("request.invalid", "quantum_rbc must be a positive integer")
    if isinstance(max_events, bool) or not isinstance(max_events, int) or max_events < 1:
        raise ChoraError("request.invalid", "max_events must be a positive integer")

    model_id = str(chora_witness["model_id"])
    witness_sha256 = str(chora_witness["witness_sha256"])
    master_seed = int(chora_witness["master_seed"])
    invariant_id = str(chora_witness["invariant_id"])
    param_point = {str(k): float(v) for k, v in (chora_witness.get("parameter_point") or {}).items()}
    ordered = list(chora_witness.get("ordered_events") or [])[:max_events]

    events: list[dict[str, Any]] = []
    for idx, raw_ev in enumerate(ordered):
        at_time_ns = int(raw_ev["step_or_time_ns"])
        tr_id = str(raw_ev["transition_id"])
        priority = int(raw_ev.get("priority", 0))
        event_id = int(raw_ev.get("event_id", idx + 1))
        kind = _classify_laplace_event_kind(tr_id, event_map)

        ev: dict[str, Any] = {
            "at_epoch": idx + 1,
            "at_time_ns": at_time_ns,
            "virtual_clock_ns": virtual_clock_start_ns + at_time_ns,
            "kind": kind,
            "source_transition_id": tr_id,
            "priority": priority,
            "event_id": event_id,
        }

        if kind == "fsync_stall":
            delay_ns = _extract_duration_ns(
                param_point,
                ("fsync_stall", "fsync_latency", "fsync", "flush_stall"),
                default_ns=65_000_000,
            )
            ev["syscall"] = "fsync"
            ev["action"] = "delay_ns"
            ev["delay_ns"] = delay_ns
            ev["delay_ms"] = round(delay_ns / 1e6, 6)
        elif kind == "packet_drop":
            ev["syscall"] = "sendto"
            ev["action"] = "drop_packet"
            ev["errno"] = "ECONNRESET"
        elif kind == "lease_expire":
            warp_ns = _extract_duration_ns(
                param_point,
                ("lease_timeout", "lease_expire", "lease_ttl", "lease"),
                default_ns=50_000_000,
            )
            ev["action"] = "virtual_clock_warp"
            ev["warp_ns"] = warp_ns
            ev["assert_invariant"] = invariant_id
        elif kind == "lock_yield":
            delay_ns = _extract_duration_ns(
                param_point,
                ("lock_hold", "lock_wait", "mutex", "futex", "lock"),
                default_ns=1_000_000,
            )
            ev["syscall"] = "futex"
            ev["action"] = "yield_ns"
            ev["delay_ns"] = delay_ns
        elif kind == "dma_stall":
            delay_ns = _extract_duration_ns(
                param_point,
                ("dma_stall", "dma_latency", "mmio", "dma"),
                default_ns=100_000,
            )
            ev["action"] = "bus_wait_ns"
            ev["delay_ns"] = delay_ns
        elif kind == "power_cut_drop_unflushed":
            ev["action"] = "drop_unflushed"
            ev["assert_post_recovery"] = invariant_id
        else:
            ev["action"] = "virtual_clock_advance"

        events.append(ev)

    safe_id = _SAFE_ID_RE.sub("_", model_id).strip("_")[:48] or "des"
    timeline: dict[str, Any] = {
        "$schema": LAPLACE_SCHEDULE_SCHEMA_URI,
        "schema": LAPLACE_SCHEDULE_SCHEMA,
        "importer": "import_chora_timeline",
        "schedule_id": f"sched_chora_{safe_id}_{witness_sha256[:12]}",
        "origin_witness_ref": f"chora.witness-v1://sha256:{witness_sha256}",
        "master_seed": master_seed,
        "virtual_clock_start_ns": virtual_clock_start_ns,
        "quantum_rbc": quantum_rbc,
        "x_scramble_mode": x_scramble_mode,
        "model_id": model_id,
        "model_sha256": str(chora_witness["model_sha256"]),
        "trajectory_id": int(chora_witness["trajectory_id"]),
        "violated_invariant_id": invariant_id,
        "violation_time_ns": int(chora_witness.get("violation_step_or_time_ns", 0)),
        "margin": float(chora_witness["margin"]),
        "parameter_point": param_point,
        "events": events,
    }
    timeline["timeline_sha256"] = _digest_u64(timeline)
    return timeline


def sweep_des_for_laplace_timeline(
    calibrated_model: Mapping[str, Any],
    *,
    event_map: Mapping[str, str] | None = None,
    virtual_clock_start_ns: int = DEFAULT_VIRTUAL_CLOCK_START_NS,
    quantum_rbc: int = DEFAULT_QUANTUM_RBC,
    x_scramble_mode: str = DEFAULT_X_SCRAMBLE_MODE,
    max_timeline_events: int = 256,
    threads: int | None = None,
    flock_path: Path | str | None = None,
    fallback_dir: Path | None = None,
    force_lane: str | None = None,
) -> dict[str, Any]:
    """Execute a deterministic ``des_calendar`` sweep and lower any minimal violating
    ``chora.witness-v1`` into a ``laplace.schedule-v1``-ready timeline payload.
    """
    schema.check("chora.model-v1", calibrated_model)
    if calibrated_model.get("mode") != "des_calendar":
        raise ChoraError(
            "laplace.mode",
            f"sweep_des_for_laplace_timeline requires mode='des_calendar', got {calibrated_model.get('mode')!r}",
        )

    receipt = kernel_v1.run_sweep(
        calibrated_model,
        threads=threads,
        flock_path=flock_path,
        fallback_dir=fallback_dir,
        force_lane=force_lane,
    )

    witness = receipt.get("min_violating_witness")
    timeline: dict[str, Any] | None = None
    if receipt["status"] == "invariant_violated" and witness is not None:
        timeline = lower_witness_to_laplace_timeline(
            witness,
            event_map=event_map,
            virtual_clock_start_ns=virtual_clock_start_ns,
            quantum_rbc=quantum_rbc,
            x_scramble_mode=x_scramble_mode,
            max_events=max_timeline_events,
        )

    return {
        "schema": LAPLACE_DES_SWEEP_RESPONSE_SCHEMA,
        "ok": True,
        "approved": receipt["status"] == "verified_envelope",
        "status": str(receipt["status"]),
        "model_id": str(receipt["model_id"]),
        "model_sha256": str(receipt["model_sha256"]),
        "input_provenance_merkle_root": str(receipt["input_provenance_merkle_root"]),
        "master_seed": int(receipt["master_seed"]),
        "output_sha256": str(receipt["output_sha256"]),
        "trajectories_executed": int(receipt["trajectories_executed"]),
        "violations_count": int(receipt["violations_count"]),
        "lane": str(receipt.get("lane", "fast")),
        "flock_wait_ms": float(receipt.get("flock_wait_ms", 0.0)),
        "missing_parameters": list(receipt.get("missing_parameters") or []),
        "rejected_parameters": list(receipt.get("rejected_parameters") or []),
        "receipt": receipt,
        "witness": witness,
        "laplace_timeline": timeline,
    }


def calibrate_from_laplace_service(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    histograms_uri: str | dict[str, Any],
    *,
    parameter_map: Mapping[str, str] | None = None,
) -> str:
    """Workspace-backed ``< 2 KiB`` service wrapper for ``calibrate_des_model_from_laplace_histograms``."""
    model_doc = ws.document(model_uri)
    hist_doc = ws.document(histograms_uri)
    calibrated, meta = calibrate_des_model_with_metadata(model_doc, hist_doc, parameter_map=parameter_map)

    calibrated_uri = ws.artifact(dumps(calibrated).encode("utf-8"), "json")
    full_uri = ws.artifact(dumps({"calibrated_model": calibrated, "metadata": meta}).encode("utf-8"), "json")
    compact: dict[str, Any] = {
        "schema": LAPLACE_CALIBRATION_RESPONSE_SCHEMA,
        "ok": True,
        "approved": meta["provenance_status"] == "ok",
        "status": meta["provenance_status"],
        "model_id": meta["model_id"],
        "mode": meta["mode"],
        "calibrated_model_uri": calibrated_uri,
        "calibrated_model_sha256": meta["calibrated_model_sha256"],
        "input_provenance_merkle_root": meta["input_provenance_merkle_root"],
        "bound_parameters": meta["bound_parameters"],
        "unbound_parameters": meta["unbound_parameters"],
        "rejected_parameters": meta["rejected_parameters"],
        "calibrated_stochastic": meta["calibrated_stochastic"],
        "spill_uri": full_uri,
    }
    return ws.fit(
        compact,
        ("calibrated_stochastic", "rejected_parameters", "unbound_parameters", "bound_parameters"),
    )


def des_sweep_for_laplace_service(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    *,
    event_map: Mapping[str, str] | None = None,
    virtual_clock_start_ns: int = DEFAULT_VIRTUAL_CLOCK_START_NS,
    quantum_rbc: int = DEFAULT_QUANTUM_RBC,
    threads: int | None = None,
    flock_path: Path | str | None = None,
) -> str:
    """Workspace-backed ``< 2 KiB`` service wrapper for ``sweep_des_for_laplace_timeline``."""
    model_doc = ws.document(model_uri)
    result = sweep_des_for_laplace_timeline(
        model_doc,
        event_map=event_map,
        virtual_clock_start_ns=virtual_clock_start_ns,
        quantum_rbc=quantum_rbc,
        threads=threads,
        flock_path=flock_path,
        fallback_dir=ws.root / ".chora",
    )

    full_uri = ws.artifact(_dumps_u64(result).encode("utf-8"), "json")
    compact: dict[str, Any] = {
        "schema": LAPLACE_DES_SWEEP_RESPONSE_SCHEMA,
        "ok": True,
        "approved": result["approved"],
        "status": result["status"],
        "model_id": result["model_id"],
        "model_sha256": result["model_sha256"],
        "input_provenance_merkle_root": result["input_provenance_merkle_root"],
        "master_seed": result["master_seed"],
        "output_sha256": result["output_sha256"],
        "trajectories_executed": result["trajectories_executed"],
        "violations_count": result["violations_count"],
        "lane": result["lane"],
        "flock_wait_ms": result["flock_wait_ms"],
        "missing_parameters": result["missing_parameters"],
        "rejected_parameters": result["rejected_parameters"],
        "spill_uri": full_uri,
    }

    if result["witness"] is not None:
        compact["witness_uri"] = ws.artifact(dumps(result["witness"]).encode("utf-8"), "json")
    if result["laplace_timeline"] is not None:
        tl = result["laplace_timeline"]
        compact["timeline_uri"] = ws.artifact(_dumps_u64(tl).encode("utf-8"), "json")
        compact["schedule_id"] = tl["schedule_id"]
        compact["origin_witness_ref"] = tl["origin_witness_ref"]
        compact["timeline_sha256"] = tl["timeline_sha256"]
        compact["timeline_events_count"] = len(tl["events"])
        compact["event_kinds"] = sorted({str(ev["kind"]) for ev in tl["events"]})

    return ws.fit(
        compact,
        (
            "event_kinds",
            "missing_parameters",
            "rejected_parameters",
            "witness_uri",
            "schedule_id",
            "input_provenance_merkle_root",
        ),
    )
