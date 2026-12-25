"""Domain I v3.0 MEV-108: Zero-Source ``chora-mev.template.json`` -> ``chora.witness-v1`` Sweep.

Executes the Logos <-> Chora co-verification seam for long-tail MEV targets:
1. Strict Zero-Source Isolation: rejects Solidity source, EVM bytecode, or file paths
   fail-closed with ``ZeroSourceViolation`` (checked before parameter completeness).
2. Strict ``needs-market`` Enforcement: never guesses missing reserves, fee rates, gas
   distributions, decay/oracle constants, or envelope bounds; stops cleanly with
   ``status = "needs-market"`` and emits ``chora-mev.template.json`` listing exact missing keys.
3. Seeded Multi-Trajectory Economic Sweep: evaluates basefee volatility, builder tip
   competition (``b in [0.10, 0.92]`` of gross EV), and latency slip (``0, 1, 2`` blocks),
   emitting a schema-validated ``chora.witness-v1`` artifact classified as ``viable_alpha``,
   ``marginal_gas_bound``, or ``dominated_by_competition`` with a deterministic ``sha256``
   witness digest.
"""

from __future__ import annotations

import copy
import math
import re
from collections.abc import Mapping
from pathlib import Path
from typing import Any

import numpy as np

from chora import schema
from chora.bridges import system_cascade
from chora.canonical import digest, dumps
from chora.errors import ChoraError, ZeroSourceViolation

MEV_SCHEMA = "chora.mev-v1"
WITNESS_SCHEMA = "chora.witness-v1"
MEV_TEMPLATE_FILENAME = "chora-mev.template.json"

DEFAULT_TRAJECTORIES = 10_000
MIN_TRAJECTORIES = 60
MAX_TRAJECTORIES = 100_000
TIP_SHARE_FLOOR = 0.10
TIP_SHARE_CEIL = 0.92
LATENCY_SLIP_BLOCKS: tuple[int, int, int] = (0, 1, 2)
WAD = 10**18

_TEMPLATE_META_KEYS = frozenset({"template_status", "missing_parameters"})

_FORBIDDEN_MEV_KEYS = frozenset(
    {
        "bytecode",
        "deployed_bytecode",
        "creation_bytecode",
        "runtime_bytecode",
        "initcode",
        "evm_bytecode",
        "abi",
        "contract_abi",
        "sol_path",
        "contract_path",
        "file_path",
        "filepath",
        "source_path",
        "repo_path",
        "local_path",
        "path",
        "paths",
        "yul",
        "opcodes",
        "disassembly",
        "ir",
        "natspec",
        "comments",
        "solidity_source",
    }
)

_EVM_BYTECODE_RE = re.compile(r"\b0x[0-9a-fA-F]{66,}\b")
_EVM_PROLOGUE_RE = re.compile(r"\b0x(?:6080604052|6060604052|60a0604052|363d3d373d3d3d363d73)", re.IGNORECASE)
_SOLIDITY_SNIPPET_RE = re.compile(
    r"\b(?:SPDX-License-Identifier|pragma\s+solidity|interface\s+[A-Za-z_]\w*\s*\{|library\s+[A-Za-z_]\w*\s*\{|"
    r"contract\s+[A-Za-z_]\w*\s*(?:is\s+[A-Za-z0-9_,\s]+)?\{|assembly\s*\{|mapping\s*\([^)]*=>)",
    re.IGNORECASE,
)
_FILE_PATH_RE = re.compile(
    r"(?:^|[\s\"'(=])(?:file://\S+|(?:\.\.?/|/)[A-Za-z0-9._-]+(?:/[A-Za-z0-9._-]+)+|[A-Za-z]:\\[A-Za-z0-9._\\-]+|"
    r"(?:contracts|src|test|scripts|lib|out|artifacts)/[A-Za-z0-9._/-]+|"
    r"[A-Za-z0-9._/-]+\.(?:sol|vy|yul|bin|hex|abi|json|rs|py|toml))\b",
    re.IGNORECASE,
)


def assert_zero_source(payload: Any, *, _path: str = "request") -> None:
    """Reject Solidity source, EVM bytecode, or file paths fail-closed (``ZeroSourceViolation``)."""
    system_cascade.assert_zero_source(payload, _path=_path)
    _scan_mev_forbidden(payload, _path=_path)


def _scan_mev_forbidden(payload: Any, *, _path: str) -> None:
    if isinstance(payload, Mapping):
        for raw_key, value in payload.items():
            key = str(raw_key)
            key_path = f"{_path}.{key}"
            if key.strip().lower() in _FORBIDDEN_MEV_KEYS:
                raise ZeroSourceViolation(
                    f"forbidden zero-source field '{key_path}': Chora MEV sweeps accept numeric/structural market snapshots only"
                )
            _scan_mev_forbidden(value, _path=key_path)
    elif isinstance(payload, (list, tuple)):
        for idx, item in enumerate(payload):
            _scan_mev_forbidden(item, _path=f"{_path}[{idx}]")
    elif isinstance(payload, (bytes, bytearray)):
        raise ZeroSourceViolation(f"raw binary/bytecode payload forbidden at '{_path}'")
    elif isinstance(payload, str):
        if _EVM_BYTECODE_RE.search(payload) or _EVM_PROLOGUE_RE.search(payload):
            raise ZeroSourceViolation(f"EVM bytecode detected at '{_path}': zero-source isolation violated")
        if _SOLIDITY_SNIPPET_RE.search(payload):
            raise ZeroSourceViolation(f"Solidity source construct detected at '{_path}': zero-source isolation violated")
        if _FILE_PATH_RE.search(payload):
            raise ZeroSourceViolation(f"file path reference detected at '{_path}': file paths are forbidden in zero-source MEV payloads")


def _strip_template_meta(document: Mapping[str, Any]) -> dict[str, Any]:
    return {k: v for k, v in document.items() if k not in _TEMPLATE_META_KEYS}


def missing_parameters(document: Mapping[str, Any]) -> list[str]:
    """Return every required ``chora.mev-v1`` key that is absent or null, without guessing defaults."""
    return system_cascade.missing_parameters(document, MEV_SCHEMA)


def build_template(
    partial: Mapping[str, Any] | None = None,
    missing: list[str] | None = None,
) -> dict[str, Any]:
    """Build ``chora-mev.template.json`` listing exact missing keys with ``template_status = 'needs-market'``."""
    if partial is not None:
        assert_zero_source(partial)
    rule_root = schema.document(MEV_SCHEMA)
    clean_partial: Mapping[str, Any] = _strip_template_meta(partial) if isinstance(partial, Mapping) else {}
    if missing is not None:
        computed_missing = list(missing)
    else:
        seed_partial = dict(clean_partial)
        seed_partial.setdefault("schema", MEV_SCHEMA)
        computed_missing = missing_parameters(seed_partial)

    def populate(rule: Mapping[str, Any], existing: Any) -> dict[str, Any]:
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
        "template_status": "needs-market",
        "missing_parameters": computed_missing,
        **body,
    }


def write_template(
    out_dir: Path,
    partial: Mapping[str, Any] | None = None,
    missing: list[str] | None = None,
    filename: str = MEV_TEMPLATE_FILENAME,
) -> Path:
    """Write ``chora-mev.template.json`` into ``out_dir``."""
    out_dir.mkdir(parents=True, exist_ok=True)
    template = build_template(partial=partial, missing=missing)
    path = out_dir / filename
    path.write_text(dumps(template), encoding="utf-8")
    return path


def _parse_envelope_bounds_wad(bounds: Any) -> tuple[int, int]:
    if not isinstance(bounds, (list, tuple)) or len(bounds) != 2:
        raise ChoraError("mev.envelope", "logos_envelope.envelope_bounds_wad must be a 2-element [min_wad, max_wad] list")
    parsed: list[int] = []
    for raw in bounds:
        if not isinstance(raw, str) or not raw.isdigit():
            raise ChoraError("mev.envelope", "envelope_bounds_wad entries must be non-negative decimal WAD strings")
        parsed.append(int(raw))
    low, high = parsed[0], parsed[1]
    if low <= 0 or high < low:
        raise ChoraError("mev.envelope", "envelope_bounds_wad must satisfy 0 < min_wad <= max_wad")
    return low, high


def check(mev: Mapping[str, Any]) -> dict[str, Any]:
    """Enforce zero-source isolation, parameter completeness, and schema/semantic invariants."""
    assert_zero_source(mev)
    cleaned = _strip_template_meta(mev)
    missing = missing_parameters(cleaned)
    if missing:
        raise ChoraError("mev.missing", "the MEV snapshot does not specify: " + ", ".join(missing))
    schema.check(MEV_SCHEMA, cleaned)
    _parse_envelope_bounds_wad(cleaned["logos_envelope"]["envelope_bounds_wad"])
    comp = cleaned["competition"]
    if comp["tip_share_max"] < comp["tip_share_min"]:
        raise ChoraError("mev.invalid", "competition.tip_share_max must be >= competition.tip_share_min")
    if comp["tip_share_min"] < TIP_SHARE_FLOOR or comp["tip_share_max"] > TIP_SHARE_CEIL:
        raise ChoraError("mev.invalid", "builder tip share must lie within [0.10, 0.92]")
    return cleaned


def _optimal_trade_size(
    size_min_usd: float,
    size_max_usd: float,
    effective_depth_usd: float,
    net_edge_fraction: float,
) -> float:
    """Closed-form concave optimum for constant-product price impact clamped to Logos envelope bounds."""
    if net_edge_fraction <= 0.0:
        return size_min_usd
    if net_edge_fraction >= 0.9999:
        return size_max_usd
    x_star = effective_depth_usd * (math.sqrt(1.0 / (1.0 - net_edge_fraction)) - 1.0)
    return min(size_max_usd, max(size_min_usd, x_star))


def _round6(value: float) -> float:
    return float(f"{value:.6f}")


def _finalize_witness(body: dict[str, Any]) -> dict[str, Any]:
    witness = body | {"witness_sha256": digest(body)}
    schema.check(WITNESS_SCHEMA, witness)
    return witness


def sweep_mev(
    mev: Mapping[str, Any],
    out: Path | None = None,
    *,
    seed: int = 0,
    trajectories: int = DEFAULT_TRAJECTORIES,
    template_filename: str = MEV_TEMPLATE_FILENAME,
) -> dict[str, Any]:
    """Execute a zero-source Domain I v3.0 MEV economic sweep -> ``chora.witness-v1``.

    - Rejects Solidity source, EVM bytecode, or file paths fail-closed (``ZeroSourceViolation``).
    - Never guesses missing reserves, fee rates, gas distributions, decay constants, or bounds:
      returns ``status = "needs-market"`` and writes ``chora-mev.template.json`` when ``out`` is given.
    - Runs seeded trajectories across basefee volatility, builder tip competition
      (``b in [0.10, 0.92]`` of gross EV), and latency slip (``0, 1, 2`` blocks), classifying the
      target as ``viable_alpha``, ``marginal_gas_bound``, or ``dominated_by_competition``.
    """
    assert_zero_source(mev)
    if not isinstance(mev, Mapping):
        raise ChoraError("mev.invalid", "MEV specification must be a JSON object")
    if isinstance(seed, bool) or not isinstance(seed, int) or seed < 0:
        raise ChoraError("mev.seed", "seed must be a non-negative integer")
    if isinstance(trajectories, bool) or not isinstance(trajectories, int) or not (MIN_TRAJECTORIES <= trajectories <= MAX_TRAJECTORIES):
        raise ChoraError("mev.trajectories", f"trajectories must be an integer between {MIN_TRAJECTORIES} and {MAX_TRAJECTORIES}")

    cleaned = _strip_template_meta(mev)
    missing = missing_parameters(cleaned)
    if missing:
        template_path_str: str | None = None
        if out is not None:
            written = write_template(out, partial=cleaned, missing=missing, filename=template_filename)
            template_path_str = str(written)
        body: dict[str, Any] = {
            "schema": WITNESS_SCHEMA,
            "status": "needs-market",
            "classification": None,
            "approved": False,
            "why": "missing required market snapshot parameters: " + ", ".join(missing),
            "name": cleaned.get("name") if isinstance(cleaned.get("name"), str) else None,
            "archetype": cleaned.get("archetype") if cleaned.get("archetype") in ("LT-01", "LT-02", "LT-03", "LT-04", "LT-05", "LT-06") else None,
            "chain_id": cleaned.get("chain_id") if isinstance(cleaned.get("chain_id"), int) and not isinstance(cleaned.get("chain_id"), bool) else None,
            "snapshot_block": cleaned.get("snapshot_block") if isinstance(cleaned.get("snapshot_block"), int) and not isinstance(cleaned.get("snapshot_block"), bool) else None,
            "numeraire": cleaned.get("numeraire") if cleaned.get("numeraire") in ("WETH", "USDC", "USDT", "WBTC") else None,
            "seed": seed,
            "trajectories": 0,
            "missing_parameters": missing,
            "template_path": template_path_str,
        }
        witness = _finalize_witness(body)
        if out is not None:
            out.mkdir(parents=True, exist_ok=True)
            (out / "witness.json").write_text(dumps(witness), encoding="utf-8")
        return witness

    cfg = check(cleaned)
    env = cfg["logos_envelope"]
    pool = cfg["pool"]
    gas = cfg["gas"]
    dyn = cfg["dynamics"]
    comp = cfg["competition"]

    min_wad, max_wad = _parse_envelope_bounds_wad(env["envelope_bounds_wad"])
    numeraire_price = float(cfg["numeraire_price_usd"])
    size_min_usd = (min_wad / WAD) * numeraire_price
    size_max_usd = (max_wad / WAD) * numeraire_price

    r_in = float(pool["reserve_in_usd"])
    r_out = float(pool["reserve_out_usd"])
    effective_depth_usd = (2.0 * r_in * r_out) / (r_in + r_out)
    gross_edge = float(env["gross_edge_bps"]) / 10_000.0
    swap_fee = float(pool["swap_fee_bps"]) / 10_000.0
    flash_fee = float(pool["flash_fee_bps"]) / 10_000.0
    fee_drag = swap_fee + flash_fee

    opt_size_usd = _optimal_trade_size(size_min_usd, size_max_usd, effective_depth_usd, gross_edge - fee_drag)
    opt_size_wad = max(min_wad, min(max_wad, round((opt_size_usd / numeraire_price) * WAD)))
    price_impact = opt_size_usd / (effective_depth_usd + opt_size_usd)

    # Split trajectories deterministically across latency slip modes (0, 1, 2 blocks).
    base_per_slip, rem = divmod(trajectories, len(LATENCY_SLIP_BLOCKS))
    counts = [base_per_slip + (1 if i < rem else 0) for i in range(len(LATENCY_SLIP_BLOCKS))]

    rng = np.random.Generator(np.random.PCG64(seed))

    gas_units = float(gas["gas_units"])
    basefee_mean = float(gas["basefee_gwei_mean"])
    basefee_vol = float(gas["basefee_gwei_volatility"])
    eth_price = float(gas["eth_price_usd"])

    decay = float(dyn["edge_decay_per_block"])
    oracle_lag = int(dyn["oracle_lag_blocks"])
    oracle_dev = float(dyn["oracle_deviation_bps"]) / 10_000.0
    price_vol = float(dyn["price_volatility_per_block"])

    tip_min = float(comp["tip_share_min"])
    tip_max = float(comp["tip_share_max"])
    rival_rate = float(comp["rival_arrival_rate"])

    all_gross: list[np.ndarray] = []
    all_gas: list[np.ndarray] = []
    all_tip: list[np.ndarray] = []
    all_net: list[np.ndarray] = []
    all_tip_shares: list[np.ndarray] = []
    all_preempted: list[np.ndarray] = []
    by_slip: dict[str, dict[str, Any]] = {}

    # Oracle lag dampens decay while the oracle remains stale, but amplifies adverse drift once crossed.
    for slip_idx, latency_blocks in enumerate(LATENCY_SLIP_BLOCKS):
        n_k = counts[slip_idx]
        z_gas = rng.standard_normal(n_k)
        sigma_g = basefee_vol * math.sqrt(latency_blocks + 1.0)
        basefee_draw = basefee_mean * np.exp(-0.5 * sigma_g * sigma_g + sigma_g * z_gas)
        gas_cost_usd = gas_units * basefee_draw * 1e-9 * eth_price

        # Edge decay over latency slip, modulated by oracle lag cushion (if oracle_lag > 0).
        effective_decay_steps = float(latency_blocks) * (0.5 if oracle_lag >= latency_blocks and oracle_lag > 0 else 1.0)
        edge_k = gross_edge * ((1.0 - decay) ** effective_decay_steps)

        if latency_blocks > 0:
            z_price = rng.standard_normal(n_k)
            adverse_drift = math.sqrt(float(latency_blocks)) * price_vol * np.maximum(0.0, z_price)
            oracle_risk = oracle_dev * (1.0 if latency_blocks > oracle_lag else 0.0) * rng.uniform(0.0, 0.5, size=n_k)
            slip_drag = adverse_drift + oracle_risk
        else:
            slip_drag = np.zeros(n_k, dtype=np.float64)

        gross_ev = opt_size_usd * (edge_k - fee_drag - price_impact - slip_drag)

        # Rival searcher preemption under latency slip > 0 (Poisson arrival hazard).
        if latency_blocks > 0 and rival_rate > 0.0:
            preempt_prob = 1.0 - math.exp(-rival_rate * float(latency_blocks))
            preempted = rng.random(n_k) < preempt_prob
        else:
            preempted = np.zeros(n_k, dtype=bool)

        # Builder tip share b in [tip_min, tip_max] subset of [0.10, 0.92].
        u_tip = rng.uniform(0.0, 1.0, size=n_k)
        # Higher rival pressure shifts tip distribution toward tip_max within [tip_min, tip_max].
        pressure = 1.0 - math.exp(-0.35 * rival_rate)
        skewed_u = u_tip ** max(0.25, 1.0 - 0.65 * pressure)
        tip_share = np.clip(tip_min + (tip_max - tip_min) * skewed_u, TIP_SHARE_FLOOR, TIP_SHARE_CEIL)

        effective_gross = np.where(preempted, 0.0, gross_ev)
        builder_tip = np.where(effective_gross > 0.0, tip_share * effective_gross, 0.0)
        net_ev = effective_gross - builder_tip - gas_cost_usd

        all_gross.append(effective_gross)
        all_gas.append(gas_cost_usd)
        all_tip.append(builder_tip)
        all_net.append(net_ev)
        all_tip_shares.append(tip_share)
        all_preempted.append(preempted)

        by_slip[str(latency_blocks)] = {
            "latency_blocks": latency_blocks,
            "trajectories": n_k,
            "mean_gross_ev_usd": _round6(float(np.mean(effective_gross))),
            "mean_gas_cost_usd": _round6(float(np.mean(gas_cost_usd))),
            "mean_net_ev_usd": _round6(float(np.mean(net_ev))),
            "profitable_share": _round6(float(np.mean(net_ev > 0.0))),
            "preemption_rate": _round6(float(np.mean(preempted))),
        }

    gross_arr = np.concatenate(all_gross)
    gas_arr = np.concatenate(all_gas)
    tip_arr = np.concatenate(all_tip)
    net_arr = np.concatenate(all_net)
    tip_share_arr = np.concatenate(all_tip_shares)
    preempt_arr = np.concatenate(all_preempted)

    mean_gross = float(np.mean(gross_arr))
    mean_gas = float(np.mean(gas_arr))
    mean_pre_tip = mean_gross - mean_gas
    mean_tip = float(np.mean(tip_arr))
    mean_net = float(np.mean(net_arr))
    p10_net = float(np.percentile(net_arr, 10))
    p50_net = float(np.percentile(net_arr, 50))
    p90_net = float(np.percentile(net_arr, 90))
    profitable_share = float(np.mean(net_arr > 0.0))
    mean_tip_share = float(np.mean(tip_share_arr))
    # Preemption rate measured over latency > 0 trajectories.
    delayed_preempt = np.concatenate(all_preempted[1:]) if len(all_preempted) > 1 else preempt_arr
    rival_preemption_rate = float(np.mean(delayed_preempt))

    gas_ratio = mean_gas / max(mean_gross, 1e-12) if mean_gross > 0.0 else math.inf
    gas_bound = (mean_gross <= 0.0) or (mean_pre_tip <= 0.0) or (gas_ratio >= 0.50)
    competition_dominated = (not gas_bound) and (
        (mean_tip_share >= 0.70 and (mean_net <= 0.0 or profitable_share < 0.50 or mean_net < 0.15 * mean_pre_tip))
        or (rival_preemption_rate >= 0.65 and profitable_share < 0.50)
        or (mean_net <= 0.0 and mean_pre_tip > 0.0)
    )

    if not gas_bound and not competition_dominated and mean_net > 0.0 and p50_net > 0.0 and profitable_share >= 0.50:
        classification = "viable_alpha"
        approved = True
        why = (
            f"viable_alpha: positive net EV (${mean_net:.2f} mean, ${p50_net:.2f} p50) across "
            f"{trajectories} seeded trajectories ({profitable_share * 100:.1f}% profitable)"
        )
    elif gas_bound or (not competition_dominated and mean_gas >= mean_tip):
        classification = "marginal_gas_bound"
        approved = False
        why = (
            f"marginal_gas_bound: gas cost (${mean_gas:.2f} mean) absorbs gross edge "
            f"(${mean_gross:.2f} mean, pre-tip EV ${mean_pre_tip:.2f})"
        )
    else:
        classification = "dominated_by_competition"
        approved = False
        why = (
            f"dominated_by_competition: pre-tip EV (${mean_pre_tip:.2f}) clears gas (${mean_gas:.2f}), "
            f"but builder tips ({mean_tip_share * 100:.1f}% share) and rival preemption "
            f"({rival_preemption_rate * 100:.1f}%) erode net EV to ${mean_net:.2f}"
        )

    body = {
        "schema": WITNESS_SCHEMA,
        "status": "ok",
        "classification": classification,
        "approved": approved,
        "why": why,
        "name": cfg["name"],
        "archetype": cfg["archetype"],
        "chain_id": int(cfg["chain_id"]),
        "snapshot_block": int(cfg["snapshot_block"]),
        "numeraire": cfg["numeraire"],
        "seed": seed,
        "trajectories": trajectories,
        "input_sha256": digest(cfg),
        "envelope_sha256": env.get("envelope_sha256"),
        "envelope_bounds_wad": list(env["envelope_bounds_wad"]),
        "optimal_trade_size_usd": _round6(opt_size_usd),
        "optimal_trade_size_wad": str(opt_size_wad),
        "summary": {
            "mean_gross_ev_usd": _round6(mean_gross),
            "mean_gas_cost_usd": _round6(mean_gas),
            "mean_pre_tip_ev_usd": _round6(mean_pre_tip),
            "mean_builder_tip_usd": _round6(mean_tip),
            "mean_net_ev_usd": _round6(mean_net),
            "p10_net_ev_usd": _round6(p10_net),
            "p50_net_ev_usd": _round6(p50_net),
            "p90_net_ev_usd": _round6(p90_net),
            "profitable_share": _round6(profitable_share),
            "mean_tip_share": _round6(mean_tip_share),
            "rival_preemption_rate": _round6(rival_preemption_rate),
        },
        "by_latency_slip": by_slip,
    }
    witness = _finalize_witness(body)
    if out is not None:
        out.mkdir(parents=True, exist_ok=True)
        (out / "witness.json").write_text(dumps(witness), encoding="utf-8")
    return witness
