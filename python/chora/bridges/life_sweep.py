"""Domain VI ADR-0019 (MODULO-203, MODULO-206): Zero-PII Stochastic Milestone & Runway Sweep.

Executes Modulo Life OS stochastic sweeps without exposing raw personal text:
1. Strict Zero-PII Isolation: rejects raw PII fields (``journal_text``, ``email``, ``name``,
   ``account_number``, ``notes``, ``ssn``, etc.), PII string patterns (emails, SSNs, phones,
   card/account numbers, multi-word prose), and source code fail-closed with ``PiiViolation``
   (a subclass of ``ZeroSourceViolation``), checked before parameter completeness.
2. Strict ``needs-parameters`` Enforcement: never fabricates missing task duration bounds,
   interruption rates, burn rates, or reserve/buffer constants; halts immediately with
   ``status = "needs-parameters"`` and emits ``chora-life.template.json`` listing exact
   missing keys.
3. Seeded Stochastic Milestone & Financial Runway Sweep: evaluates Beta-PERT task durations
   plus Poisson-Gamma interruption overhead (``p50``/``p80``/``p95`` completion hours & ISO
   dates, ``chora_p80_completion_prob``) and ``personal_vault`` cashflow/runway trajectories
   (``p10``/``p50``/``p80``/``p95`` runway months, ``buffer_survival_prob``), emitting a
   schema-validated ``chora.witness-v1`` artifact with deterministic ``witness_sha256``.
"""

from __future__ import annotations

import copy
import math
import re
from collections.abc import Mapping
from datetime import date, timedelta
from pathlib import Path
from typing import Any

import numpy as np

from chora import schema
from chora.bridges import system_cascade
from chora.canonical import digest, dumps
from chora.errors import ChoraError, PiiViolation

LIFE_SCHEMA = "chora.life-v1"
LIFE_TEMPLATE_SCHEMA = "aristoteles.chora.life_template-v1"
WITNESS_SCHEMA = "chora.witness-v1"
LIFE_TEMPLATE_FILENAME = "chora-life.template.json"

DEFAULT_ITERATIONS = 10_000
MIN_ITERATIONS = 60
MAX_ITERATIONS = 100_000

_TEMPLATE_META_KEYS = frozenset({"template_status", "missing_parameters"})

_FORBIDDEN_PII_KEYS = frozenset(
    {
        "journal_text",
        "journal",
        "diary",
        "email",
        "email_address",
        "e_mail",
        "name",
        "full_name",
        "first_name",
        "last_name",
        "user_name",
        "username",
        "owner_name",
        "person",
        "person_name",
        "account_number",
        "account_id",
        "bank_account",
        "bank_name",
        "iban",
        "routing_number",
        "card_number",
        "credit_card",
        "notes",
        "note",
        "free_text",
        "freetext",
        "memo",
        "comment",
        "comments",
        "description",
        "title",
        "task_title",
        "epic_title",
        "task_name",
        "epic_name",
        "ssn",
        "social_security",
        "social_security_number",
        "tax_id",
        "tin",
        "ein",
        "passport",
        "passport_number",
        "phone",
        "phone_number",
        "mobile",
        "address",
        "street_address",
        "home_address",
        "dob",
        "date_of_birth",
        "birthdate",
        "birthday",
        "health_notes",
        "medical",
        "medical_notes",
        "diagnosis",
        "prescription",
        "raw_text",
        "content",
        "body",
        "text",
        "prompt",
        "secret",
        "password",
        "token",
    }
)

_EMAIL_RE = re.compile(r"\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b")
_SSN_RE = re.compile(r"\b\d{3}-\d{2}-\d{4}\b")
_CARD_OR_ACCOUNT_RE = re.compile(r"(?<!\d)(?:\d[ -]?){13,19}(?!\d)")
_PHONE_RE = re.compile(r"(?<!\d)(?:\+\d{1,3}[\s.-]?)?\(?\d{3}\)?[\s.-]\d{3}[\s.-]\d{4}(?!\d)")
_SAFE_TOKEN_RE = re.compile(r"^[A-Za-z0-9_.:-]+$")
_PII_TOKEN_SUBSTRINGS = ("email", "ssn", "account_number", "journal", "password", "passport", "credit_card", "home_address")


def assert_zero_pii_uri(uri: str) -> None:
    """Validate a workspace URI string for zero-source / zero-PII invariants."""
    system_cascade.assert_zero_source(uri, _path="request.uri")
    _scan_pii_string(uri, _path="request.uri", allow_path_chars=True)


def assert_zero_pii(payload: Any, *, _path: str = "request") -> None:
    """Reject raw PII fields, PII text patterns, free-text prose, and source code fail-closed."""
    system_cascade.assert_zero_source(payload, _path=_path)
    _scan_life_pii(payload, _path=_path)


def _scan_pii_string(value: str, *, _path: str, allow_path_chars: bool = False) -> None:
    if _EMAIL_RE.search(value):
        raise PiiViolation(f"email address detected at '{_path}': personal_vault sweeps require anonymized numeric inputs only")
    if _SSN_RE.search(value):
        raise PiiViolation(f"SSN pattern detected at '{_path}': PII is strictly forbidden")
    if _PHONE_RE.search(value):
        raise PiiViolation(f"phone number pattern detected at '{_path}': PII is strictly forbidden")
    if _CARD_OR_ACCOUNT_RE.search(value):
        raise PiiViolation(f"account or card number pattern detected at '{_path}': PII is strictly forbidden")
    if "\n" in value or "\r" in value:
        raise PiiViolation(f"multiline text detected at '{_path}': raw notes/journal text is forbidden")
    if not allow_path_chars and value and not _SAFE_TOKEN_RE.fullmatch(value):
        raise PiiViolation(
            f"free-text or non-identifier string detected at '{_path}': only anonymized opaque tokens, ISO dates, and numeric constants are permitted"
        )


def _scan_life_pii(payload: Any, *, _path: str) -> None:
    if isinstance(payload, Mapping):
        for raw_key, value in payload.items():
            key = str(raw_key)
            key_low = key.strip().lower()
            key_path = f"{_path}.{key}"
            if key_low in _FORBIDDEN_PII_KEYS or any(sub in key_low for sub in _PII_TOKEN_SUBSTRINGS):
                raise PiiViolation(
                    f"forbidden PII field '{key_path}': Chora life sweeps reject raw personal/identity text fail-closed"
                )
            _scan_life_pii(value, _path=key_path)
    elif isinstance(payload, (list, tuple)):
        for idx, item in enumerate(payload):
            _scan_life_pii(item, _path=f"{_path}[{idx}]")
    elif isinstance(payload, (bytes, bytearray)):
        raise PiiViolation(f"raw binary payload forbidden at '{_path}'")
    elif isinstance(payload, str):
        # Allow template meta missing_parameters paths like "milestone_plan.tasks[0].pessimistic_hours"
        if _path.startswith("request.missing_parameters["):
            _scan_pii_string(payload, _path=_path, allow_path_chars=True)
        else:
            _scan_pii_string(payload, _path=_path)


def _strip_template_meta(document: Mapping[str, Any]) -> dict[str, Any]:
    return {k: v for k, v in document.items() if k not in _TEMPLATE_META_KEYS}


def _resolve_mode(document: Mapping[str, Any]) -> str:
    raw = document.get("mode")
    if raw is None:
        return "both"
    if raw in ("both", "milestone", "runway"):
        return str(raw)
    raise ChoraError("life.mode", "mode must be 'both', 'milestone', or 'runway'")


def missing_parameters(document: Mapping[str, Any]) -> list[str]:
    """Return every required ``chora.life-v1`` key that is absent, null, or empty without guessing defaults."""
    rule_root = schema.document(LIFE_SCHEMA)
    props = rule_root["properties"]
    mode = _resolve_mode(document)
    missing: list[str] = []

    for top_key in rule_root.get("required", []):
        if top_key not in document or document[top_key] is None:
            missing.append(top_key)

    need_milestone = mode in ("both", "milestone")
    need_runway = mode in ("both", "runway")

    if need_milestone:
        mp_rule = props["milestone_plan"]
        mp_val = document.get("milestone_plan")
        if not isinstance(mp_val, Mapping):
            for sub_key in mp_rule["required"]:
                missing.append(f"milestone_plan.{sub_key}")
        else:
            for sub_key in mp_rule["required"]:
                key_path = f"milestone_plan.{sub_key}"
                if sub_key not in mp_val or mp_val[sub_key] is None:
                    missing.append(key_path)
                elif sub_key == "tasks":
                    tasks = mp_val["tasks"]
                    if isinstance(tasks, list):
                        if len(tasks) == 0:
                            missing.append(key_path)
                        else:
                            task_req = mp_rule["properties"]["tasks"]["items"]["required"]
                            for idx, task in enumerate(tasks):
                                if not isinstance(task, Mapping):
                                    missing.append(f"{key_path}[{idx}]")
                                else:
                                    for t_key in task_req:
                                        if t_key not in task or task[t_key] is None:
                                            missing.append(f"{key_path}[{idx}].{t_key}")

    if need_runway:
        fr_rule = props["financial_runway"]
        fr_val = document.get("financial_runway")
        if not isinstance(fr_val, Mapping):
            for sub_key in fr_rule["required"]:
                missing.append(f"financial_runway.{sub_key}")
        else:
            for sub_key in fr_rule["required"]:
                key_path = f"financial_runway.{sub_key}"
                if sub_key not in fr_val or fr_val[sub_key] is None:
                    missing.append(key_path)
            for vec_key in ("monthly_burn_vector", "monthly_inflow_vector"):
                vec = fr_val.get(vec_key)
                if isinstance(vec, list):
                    for idx, elem in enumerate(vec):
                        if elem is None:
                            missing.append(f"financial_runway.{vec_key}[{idx}]")

    return missing


def build_template(
    partial: Mapping[str, Any] | None = None,
    missing: list[str] | None = None,
) -> dict[str, Any]:
    """Build ``chora-life.template.json`` listing exact missing keys with ``template_status = 'needs-parameters'``."""
    if partial is not None:
        assert_zero_pii(partial)
    rule_root = schema.document(LIFE_SCHEMA)
    props = rule_root["properties"]
    clean_partial: Mapping[str, Any] = _strip_template_meta(partial) if isinstance(partial, Mapping) else {}
    mode = _resolve_mode(clean_partial)
    if missing is not None:
        computed_missing = list(missing)
    else:
        seed_partial = dict(clean_partial)
        seed_partial.setdefault("schema", LIFE_TEMPLATE_SCHEMA)
        computed_missing = missing_parameters(seed_partial)

    def populate_section(section_rule: Mapping[str, Any], existing: Any) -> dict[str, Any]:
        existing_map = existing if isinstance(existing, Mapping) else {}
        out: dict[str, Any] = {}
        for key in section_rule.get("required", []):
            if key in existing_map and existing_map[key] is not None:
                out[key] = copy.deepcopy(existing_map[key])
            else:
                out[key] = None
        return out

    raw_schema = clean_partial.get("schema")
    out_schema = raw_schema if raw_schema in (LIFE_TEMPLATE_SCHEMA, LIFE_SCHEMA) else LIFE_TEMPLATE_SCHEMA
    result: dict[str, Any] = {
        "schema": out_schema,
        "template_status": "needs-parameters",
        "missing_parameters": computed_missing,
        "cycle_id": copy.deepcopy(clean_partial["cycle_id"]) if clean_partial.get("cycle_id") is not None else None,
        "custody_tier": copy.deepcopy(clean_partial["custody_tier"]) if clean_partial.get("custody_tier") is not None else None,
        "start_date": copy.deepcopy(clean_partial["start_date"]) if clean_partial.get("start_date") is not None else None,
    }
    if "mode" in clean_partial and clean_partial["mode"] is not None:
        result["mode"] = clean_partial["mode"]
    if mode in ("both", "milestone"):
        result["milestone_plan"] = populate_section(props["milestone_plan"], clean_partial.get("milestone_plan"))
    if mode in ("both", "runway"):
        result["financial_runway"] = populate_section(props["financial_runway"], clean_partial.get("financial_runway"))
    return result


def write_template(
    out_dir: Path,
    partial: Mapping[str, Any] | None = None,
    missing: list[str] | None = None,
    filename: str = LIFE_TEMPLATE_FILENAME,
) -> Path:
    """Write ``chora-life.template.json`` into ``out_dir``."""
    out_dir.mkdir(parents=True, exist_ok=True)
    template = build_template(partial=partial, missing=missing)
    path = out_dir / filename
    path.write_text(dumps(template), encoding="utf-8")
    return path


def _parse_iso_date(raw: str) -> date:
    try:
        return date.fromisoformat(raw)
    except ValueError:
        raise ChoraError("life.date", f"invalid ISO start_date '{raw}'") from None


def check(life: Mapping[str, Any]) -> dict[str, Any]:
    """Enforce zero-PII isolation, strict parameter completeness, and schema/semantic invariants."""
    assert_zero_pii(life)
    cleaned = _strip_template_meta(life)
    policy = cleaned.get("sweep_policy")
    if isinstance(policy, Mapping) and policy.get("require_explicit_params") is False:
        raise ChoraError("life.explicit_params", "sweep_policy.require_explicit_params cannot be false")
    missing = missing_parameters(cleaned)
    if missing:
        raise ChoraError("life.missing", "the life spec does not specify: " + ", ".join(missing))
    schema.check(LIFE_SCHEMA, cleaned)
    _parse_iso_date(cleaned["start_date"])

    mode = _resolve_mode(cleaned)
    if mode in ("both", "milestone"):
        for idx, task in enumerate(cleaned["milestone_plan"]["tasks"]):
            o = float(task["optimistic_hours"])
            m = float(task["likely_hours"])
            p = float(task["pessimistic_hours"])
            if not (o <= m <= p):
                raise ChoraError(
                    "life.invalid",
                    f"milestone_plan.tasks[{idx}] must satisfy optimistic_hours <= likely_hours <= pessimistic_hours",
                )
    return cleaned


def _round6(value: float) -> float:
    return float(f"{value:.6f}")


def _finalize_witness(body: dict[str, Any]) -> dict[str, Any]:
    witness = body | {"witness_sha256": digest(body)}
    schema.check(WITNESS_SCHEMA, witness)
    return witness


def _resolve_seed_and_iterations(
    cleaned: Mapping[str, Any],
    seed: int | None,
    iterations: int | None,
) -> tuple[int, int]:
    policy = cleaned.get("sweep_policy")
    policy_map = policy if isinstance(policy, Mapping) else {}
    raw_seed = seed if seed is not None else policy_map.get("seed", 0)
    raw_iter = iterations if iterations is not None else policy_map.get("iterations", DEFAULT_ITERATIONS)
    if isinstance(raw_seed, bool) or not isinstance(raw_seed, int) or raw_seed < 0:
        raise ChoraError("life.seed", "seed must be a non-negative integer")
    if isinstance(raw_iter, bool) or not isinstance(raw_iter, int) or not (MIN_ITERATIONS <= raw_iter <= MAX_ITERATIONS):
        raise ChoraError("life.iterations", f"iterations must be an integer between {MIN_ITERATIONS} and {MAX_ITERATIONS}")
    return raw_seed, raw_iter


def _sample_pert(rng: np.random.Generator, o: float, m: float, p: float, size: int) -> np.ndarray:
    """Modified Beta-PERT distribution strictly bounded on [o, p]."""
    if p <= o:
        return np.full(size, o, dtype=np.float64)
    span = p - o
    alpha = 1.0 + 4.0 * (m - o) / span
    beta = 1.0 + 4.0 * (p - m) / span
    return o + span * rng.beta(alpha, beta, size=size)


def _hours_to_date(start: date, hours: float, allocated_hours_per_week: float) -> str:
    days = math.ceil((max(0.0, hours) / allocated_hours_per_week) * 7.0)
    return (start + timedelta(days=days)).isoformat()


def _sweep_milestones(
    rng: np.random.Generator,
    mp: Mapping[str, Any],
    start: date,
    iterations: int,
) -> dict[str, Any]:
    allocated_wk = float(mp["allocated_hours_per_week"])
    deadline_hours = float(mp["deadline_hours"])
    int_rate = float(mp["interruption_arrival_rate_per_hour"])
    int_dur = float(mp["interruption_duration_hours_mean"])

    total_work = np.zeros(iterations, dtype=np.float64)
    per_task: list[dict[str, Any]] = []
    for task in mp["tasks"]:
        draws = _sample_pert(
            rng,
            float(task["optimistic_hours"]),
            float(task["likely_hours"]),
            float(task["pessimistic_hours"]),
            iterations,
        )
        total_work += draws
        per_task.append(
            {
                "task_id": str(task["task_id"]),
                "mean_hours": _round6(float(np.mean(draws))),
                "p50_hours": _round6(float(np.percentile(draws, 50))),
                "p80_hours": _round6(float(np.percentile(draws, 80))),
                "p95_hours": _round6(float(np.percentile(draws, 95))),
            }
        )

    if int_rate > 0.0 and int_dur > 0.0:
        arrivals = rng.poisson(int_rate * total_work)
        interruption_hours = np.zeros(iterations, dtype=np.float64)
        pos = arrivals > 0
        if np.any(pos):
            interruption_hours[pos] = rng.gamma(arrivals[pos].astype(np.float64), scale=int_dur)
    else:
        interruption_hours = np.zeros(iterations, dtype=np.float64)

    total_hours = total_work + interruption_hours
    mean_h = float(np.mean(total_hours))
    p50_h = float(np.percentile(total_hours, 50))
    p80_h = float(np.percentile(total_hours, 80))
    p95_h = float(np.percentile(total_hours, 95))
    p80_buffer = deadline_hours - p80_h
    completion_prob = float(np.mean(total_hours <= deadline_hours))
    pass_milestone = (p80_buffer > 0.0) and (completion_prob >= 0.80)

    return {
        "mean_hours": _round6(mean_h),
        "p50_hours": _round6(p50_h),
        "p80_hours": _round6(p80_h),
        "p95_hours": _round6(p95_h),
        "p50_completion_date": _hours_to_date(start, p50_h, allocated_wk),
        "p80_completion_date": _hours_to_date(start, p80_h, allocated_wk),
        "p95_completion_date": _hours_to_date(start, p95_h, allocated_wk),
        "deadline_hours": _round6(deadline_hours),
        "p80_buffer_hours": _round6(p80_buffer),
        "chora_p80_completion_prob": _round6(completion_prob),
        "pass_milestone": pass_milestone,
        "per_task": per_task,
    }


def _sweep_runway(
    rng: np.random.Generator,
    fr: Mapping[str, Any],
    iterations: int,
) -> dict[str, Any]:
    reserve = float(fr["liquid_reserve_units"])
    burn_mean = float(fr["monthly_burn_mean"])
    burn_std = float(fr["monthly_burn_std"])
    inflow_mean = float(fr["monthly_inflow_mean"])
    inflow_std = float(fr["monthly_inflow_std"])
    min_buffer = float(fr["min_buffer_units"])
    target_months = int(fr["target_runway_months"])
    shock_prob = float(fr["shock_probability_per_month"])
    shock_mean = float(fr["shock_magnitude_mean"])
    burn_vec: list[float] | None = [float(x) for x in fr["monthly_burn_vector"]] if "monthly_burn_vector" in fr else None
    inflow_vec: list[float] | None = [float(x) for x in fr["monthly_inflow_vector"]] if "monthly_inflow_vector" in fr else None

    horizon = min(240, max(target_months * 2, 60))
    balance = np.full(iterations, reserve, dtype=np.float64)
    breached_buffer = balance < min_buffer
    breached_solvency = balance <= 0.0
    runway_months = np.where(breached_buffer, 0.0, float(horizon))

    target_survived_buffer = ~breached_buffer
    target_survived_solvency = ~breached_solvency
    terminal_balance = balance.copy()

    for month in range(1, horizon + 1):
        b_mu = burn_vec[month - 1] if (burn_vec is not None and month - 1 < len(burn_vec)) else burn_mean
        i_mu = inflow_vec[month - 1] if (inflow_vec is not None and month - 1 < len(inflow_vec)) else inflow_mean

        burn_draw = np.maximum(0.0, rng.normal(b_mu, burn_std, size=iterations)) if burn_std > 0.0 else np.full(iterations, b_mu)
        inflow_draw = np.maximum(0.0, rng.normal(i_mu, inflow_std, size=iterations)) if inflow_std > 0.0 else np.full(iterations, i_mu)

        if shock_prob > 0.0 and shock_mean > 0.0:
            shock_hits = rng.random(iterations) < shock_prob
            shock_draw = np.where(shock_hits, rng.exponential(shock_mean, size=iterations), 0.0)
        else:
            shock_draw = np.zeros(iterations, dtype=np.float64)

        prev_balance = balance.copy()
        balance = prev_balance + inflow_draw - burn_draw - shock_draw

        newly_breached = (~breached_buffer) & (balance < min_buffer)
        if np.any(newly_breached):
            drop = np.maximum(prev_balance[newly_breached] - balance[newly_breached], 1e-9)
            frac = np.clip((prev_balance[newly_breached] - min_buffer) / drop, 0.0, 1.0)
            runway_months[newly_breached] = (month - 1) + frac
            breached_buffer |= newly_breached

        breached_solvency |= balance <= 0.0

        if month == target_months:
            target_survived_buffer = ~breached_buffer
            target_survived_solvency = ~breached_solvency
            terminal_balance = balance.copy()

    p10_rm = float(np.percentile(runway_months, 10))
    p50_rm = float(np.percentile(runway_months, 50))
    p80_rm = float(np.percentile(runway_months, 80))
    p95_rm = float(np.percentile(runway_months, 95))
    mean_rm = float(np.mean(runway_months))
    buffer_surv = float(np.mean(target_survived_buffer))
    solvency_prob = float(np.mean(target_survived_solvency))
    p10_term = float(np.percentile(terminal_balance, 10))
    p50_term = float(np.percentile(terminal_balance, 50))
    pass_runway = (buffer_surv >= 0.80) and (p50_rm >= float(target_months))

    return {
        "target_runway_months": target_months,
        "mean_runway_months": _round6(mean_rm),
        "p10_runway_months": _round6(p10_rm),
        "p50_runway_months": _round6(p50_rm),
        "p80_runway_months": _round6(p80_rm),
        "p95_runway_months": _round6(p95_rm),
        "buffer_survival_prob": _round6(buffer_surv),
        "solvency_prob": _round6(solvency_prob),
        "p10_terminal_balance_units": _round6(p10_term),
        "p50_terminal_balance_units": _round6(p50_term),
        "pass_runway": pass_runway,
    }


def sweep_life(
    life: Mapping[str, Any],
    out: Path | None = None,
    *,
    seed: int | None = None,
    iterations: int | None = None,
    template_filename: str = LIFE_TEMPLATE_FILENAME,
) -> dict[str, Any]:
    """Execute a zero-PII Domain VI stochastic milestone & financial runway sweep -> ``chora.witness-v1``.

    - Rejects raw PII fields (``journal_text``, ``email``, ``name``, ``account_number``, ``notes``,
      ``ssn``, etc.), PII text patterns, and free-text prose fail-closed (``PiiViolation``).
    - Enforces ``needs-parameters`` whenever any required duration, interruption, burn, or reserve
      constant is missing or ``null``, emitting ``chora-life.template.json`` listing exact missing keys.
    - Sweeps stochastic milestone completion (``p50``/``p80``/``p95`` hours & dates,
      ``chora_p80_completion_prob``) and financial runway months / buffer survival probability,
      emitting a schema-validated ``chora.witness-v1`` with deterministic ``witness_sha256``.
    """
    assert_zero_pii(life)
    if not isinstance(life, Mapping):
        raise ChoraError("life.invalid", "life specification must be a JSON object")

    cleaned = _strip_template_meta(life)
    policy = cleaned.get("sweep_policy")
    if isinstance(policy, Mapping) and policy.get("require_explicit_params") is False:
        raise ChoraError("life.explicit_params", "sweep_policy.require_explicit_params cannot be false")

    mode = _resolve_mode(cleaned)
    resolved_seed, resolved_iterations = _resolve_seed_and_iterations(cleaned, seed, iterations)
    missing = missing_parameters(cleaned)
    if missing:
        template_path_str: str | None = None
        if out is not None:
            written = write_template(out, partial=cleaned, missing=missing, filename=template_filename)
            template_path_str = str(written)
        body: dict[str, Any] = {
            "schema": WITNESS_SCHEMA,
            "domain": "life",
            "status": "needs-parameters",
            "approved": False,
            "why": "missing required life sweep parameters: " + ", ".join(missing),
            "cycle_id": cleaned.get("cycle_id") if isinstance(cleaned.get("cycle_id"), str) else None,
            "custody_tier": cleaned.get("custody_tier") if isinstance(cleaned.get("custody_tier"), str) else None,
            "mode": mode,
            "seed": resolved_seed,
            "iterations": 0,
            "missing_parameters": missing,
            "template_path": template_path_str,
            "chora_p80_completion_prob": None,
            "buffer_survival_prob": None,
            "milestone_summary": None,
            "runway_summary": None,
        }
        witness = _finalize_witness(body)
        if out is not None:
            out.mkdir(parents=True, exist_ok=True)
            (out / "witness.json").write_text(dumps(witness), encoding="utf-8")
        return witness

    cfg = check(cleaned)
    start = _parse_iso_date(cfg["start_date"])
    rng = np.random.Generator(np.random.PCG64(resolved_seed))

    milestone_summary: dict[str, Any] | None = None
    runway_summary: dict[str, Any] | None = None

    if mode in ("both", "milestone"):
        milestone_summary = _sweep_milestones(rng, cfg["milestone_plan"], start, resolved_iterations)
    if mode in ("both", "runway"):
        runway_summary = _sweep_runway(rng, cfg["financial_runway"], resolved_iterations)

    m_pass = milestone_summary["pass_milestone"] if milestone_summary is not None else True
    r_pass = runway_summary["pass_runway"] if runway_summary is not None else True
    approved = bool(m_pass and r_pass)

    parts: list[str] = []
    if milestone_summary is not None:
        parts.append(
            f"milestone p50={milestone_summary['p50_hours']:.2f}h p80={milestone_summary['p80_hours']:.2f}h "
            f"p95={milestone_summary['p95_hours']:.2f}h (P<=deadline={milestone_summary['chora_p80_completion_prob']:.3f})"
        )
    if runway_summary is not None:
        parts.append(
            f"runway p50={runway_summary['p50_runway_months']:.2f}m "
            f"(buffer_survival_prob={runway_summary['buffer_survival_prob']:.3f} over {runway_summary['target_runway_months']}m)"
        )
    why = ("life_sweep_pass: " if approved else "life_sweep_risk: ") + "; ".join(parts)

    body = {
        "schema": WITNESS_SCHEMA,
        "domain": "life",
        "status": "ok",
        "approved": approved,
        "why": why,
        "cycle_id": cfg["cycle_id"],
        "custody_tier": cfg["custody_tier"],
        "mode": mode,
        "seed": resolved_seed,
        "iterations": resolved_iterations,
        "input_sha256": digest(cfg),
        "chora_p80_completion_prob": milestone_summary["chora_p80_completion_prob"] if milestone_summary is not None else None,
        "buffer_survival_prob": runway_summary["buffer_survival_prob"] if runway_summary is not None else None,
        "milestone_summary": milestone_summary,
        "runway_summary": runway_summary,
    }
    witness = _finalize_witness(body)
    if out is not None:
        out.mkdir(parents=True, exist_ok=True)
        (out / "witness.json").write_text(dumps(witness), encoding="utf-8")
    return witness
